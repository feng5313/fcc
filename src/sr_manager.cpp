// ============================================================================
// icc — SR 集成管理器实现
// ============================================================================
#ifdef ICC_HAS_OPENCV

#include "sr_manager.h"
#include "sr_engine.h"
#include "config.h"
#include "viewer.h"
#include "texture_cache.h"
#include "image_decoder.h"
#include "render_backend.h"
#include "log.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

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

/// 从像素缓存中提取指定区域为 cv::Mat (BGR)
static cv::Mat extractRegionBGR(const std::string& imagePath, int rx, int ry, int rw, int rh) {
    // 从像素缓存获取RGBA数据
    PixelData pd;
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        auto it = g_pixelCache.find(imagePath);
        if (it == g_pixelCache.end()) return cv::Mat();
        pd = it->second;
    }
    if (!pd.pixels || pd.w <= 0 || pd.h <= 0) return cv::Mat();

    // pd.w/pd.h 是降采样后的实际像素尺寸（与 currentTexW/currentTexH 一致）
    // 区域坐标基于 calcVisibleRegion，它也用 currentTexW/currentTexH 计算
    // 所以这里直接使用 pd.w/pd.h 作为纹理尺寸
    int texW = pd.w;
    int texH = pd.h;

    // 钳制区域
    rx = std::max(0, std::min(rx, texW - 1));
    ry = std::max(0, std::min(ry, texH - 1));
    rw = std::min(rw, texW - rx);
    rh = std::min(rh, texH - ry);
    if (rw < 8 || rh < 8) return cv::Mat();

    // 创建 RGBA Mat (top-to-bottom, 标准图像坐标)
    cv::Mat rgba(texH, texW, CV_8UC4, pd.pixels->data());
    cv::Mat region = rgba(cv::Rect(rx, ry, rw, rh)).clone();

    // 转为 BGR
    cv::Mat bgr;
    cv::cvtColor(region, bgr, cv::COLOR_RGBA2BGR);
    return bgr;
}

/// 检查是否应该触发SR
static bool shouldTriggerSR(double curTime) {
    auto& v = g_viewer;
    auto& sr = g_srManager;
    if (!sr.enabled || !sr.engineReady) return false;
    if (v.isVideo || v.isAnimatedGif) return false;
    if (!v.dimsLoaded || !v.textureId) return false;
    if (v.isDragging || v.zoomAnimating || v.rotAnimating) return false;
    if ((int)std::round(v.rotation) % 90 != 0) return false; // 只支持0/90/180/270
    if (g_overlay.isDrawing || g_overlay.isDraggingPoint || g_overlay.isDraggingCurve) return false;

    // 检查停止操作时间
    double idleTime = curTime - sr.lastInteractionTime;
    if (idleTime < g_config.srIdleMs / 1000.0) return false;

    // 计算实际缩放比例 (相对于原始像素)
    float fitRatio = v.baseW / (float)v.currentNaturalW;
    float actualZoom = fitRatio * v.scale;

    // 显示尺寸
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;

    // 触发条件（均需停止操作300ms后）:
    // 1. 高或宽之一超过全屏的150%
    // 2. 未超全屏但缩放比例超过200%
    bool exceedsFullscreen150 = (dispW >= v.screenW * g_config.srTriggerZoomFullscreen ||
                                  dispH >= v.screenH * g_config.srTriggerZoomFullscreen);
    bool notExceedBut200 = (dispW < v.screenW && dispH < v.screenH &&
                             actualZoom >= g_config.srTriggerZoomSmall);

    bool trigger = exceedsFullscreen150 || notExceedBut200;

    return trigger;
}

/// 计算当前屏幕可见区域在源纹理中的像素坐标
static void calcVisibleRegion(int& outX, int& outY, int& outW, int& outH) {
    auto& v = g_viewer;
    int texW = v.currentTexW;
    int texH = v.currentTexH;

    // 屏幕中心对应的纹理坐标
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;

    // 显示尺寸
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;

    // 纹理像素到屏幕像素的映射
    float screenToTexX = texW / dispW;
    float screenToTexY = texH / dispH;

    // 屏幕原点 (0,0) 在纹理中的位置
    float texOriginX = cx - dispW * 0.5f;
    float texOriginY = cy - dispH * 0.5f;

    // 屏幕可见区域对应的纹理区域
    float visTexX = -texOriginX * screenToTexX;
    float visTexY = -texOriginY * screenToTexY;
    float visTexW = v.screenW * screenToTexX;
    float visTexH = v.screenH * screenToTexY;

    // 钳制到纹理范围
    int x0 = std::max(0, (int)visTexX);
    int y0 = std::max(0, (int)visTexY);
    int x1 = std::min(texW, (int)(visTexX + visTexW));
    int y1 = std::min(texH, (int)(visTexY + visTexH));

    outX = x0; outY = y0;
    outW = x1 - x0; outH = y1 - y0;
}

// ---- 公共接口 ----
void initSRManager() {
    auto& sr = g_srManager;
    sr.enabled = g_config.srEnabled;

    if (!sr.enabled) {
        dbgPrint("[SR] 功能已禁用\n");
        return;
    }

    // 解析模型路径（相对于exe目录向上搜索）
    fs::path modelPath = g_config.srModelPath;
    if (!modelPath.is_absolute()) {
        fs::path resolved;
#ifdef _WIN32
        char exePath[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            fs::path exeDir = fs::path(exePath).parent_path();
            // 向上搜索最多4级目录
            fs::path dir = exeDir;
            for (int i = 0; i < 4 && resolved.empty(); i++) {
                fs::path tryPath = dir / modelPath;
                if (fs::exists(tryPath)) resolved = tryPath;
                dir = dir.parent_path();
            }
        }
#endif
        // 也尝试当前工作目录
        if (resolved.empty()) {
            fs::path tryPath = fs::current_path() / modelPath;
            if (fs::exists(tryPath)) resolved = tryPath;
        }
        if (!resolved.empty()) {
            modelPath = resolved;
        }
    }

    if (!fs::exists(modelPath)) {
        dbgPrint("[SR] 模型文件不存在: %s\n", modelPath.string().c_str());
        sr.enabled = false;
        return;
    }

    auto& engine = SREngine::instance();
    engine.setMemoryPct(g_config.srMemoryPct);
    sr.engineReady = engine.init(modelPath.string(), g_config.srGpuDevice,
                                  g_config.srTileSize, g_config.srTileOverlap);
    if (!sr.engineReady) {
        dbgPrint("[SR] 引擎初始化失败，SR功能禁用\n");
        sr.enabled = false;
    }
}

void shutdownSRManager() {
    auto& sr = g_srManager;
    // 清理SR纹理
    if (sr.srState.srTexHandle != render::INVALID_TEX && render::g_backend) {
        render::g_backend->destroyTexture(sr.srState.srTexHandle);
        sr.srState.srTexHandle = render::INVALID_TEX;
    }
    SREngine::instance().shutdown();
}

void onImageChangedSR() {
    auto& sr = g_srManager;
    auto& v = g_viewer;

    // 如果有SR纹理，销毁并恢复原始纹理
    if (sr.srState.srTexHandle != render::INVALID_TEX) {
        if (render::g_backend) render::g_backend->destroyTexture(sr.srState.srTexHandle);
        sr.srState.srTexHandle = render::INVALID_TEX;
    }

    // 恢复原始状态
    if (sr.currentLevel > 0) {
        if (sr.originalTextureId) {
            v.textureId = sr.originalTextureId;
            v.baseW = sr.originalBaseW;
            v.baseH = sr.originalBaseH;
            v.currentTexW = sr.originalTexW;
            v.currentTexH = sr.originalTexH;
        }
    }

    sr.currentLevel = 0;
    sr.srState = SRLevelState();
    sr.triggerPending = false;
    sr.originalTexHandle = render::INVALID_TEX;
    sr.originalTextureId = 0;
}

void notifySRInteraction(double curTime) {
    auto& sr = g_srManager;
    sr.lastInteractionTime = curTime;

    // 如果用户开始交互，且SR已激活，检查是否需要回退到原始纹理
    // 如果偏移/缩放变化超过阈值，回退
    // 简化：任何新的缩放/拖动都标记需要重新评估
    sr.triggerPending = false;
}

static void applySRResult(const SRResult& result) {
    auto& sr = g_srManager;
    auto& v = g_viewer;

    if (!result.success || result.output.empty()) return;

    // SR输出是BGR uint8，后端需要RGBA
    cv::Mat rgba;
    cv::cvtColor(result.output, rgba, cv::COLOR_BGR2RGBA);

    // 创建新纹理
    render::TexHandle newTex = render::g_backend->createTexture(
        rgba.data, rgba.cols, rgba.rows);
    if (newTex == render::INVALID_TEX) {
        dbgPrint("[SR] 创建纹理失败\n");
        return;
    }

    // 保存原始状态（首次SR时）
    if (sr.currentLevel == 0) {
        sr.originalTextureId = v.textureId;
        sr.originalBaseW = v.baseW;
        sr.originalBaseH = v.baseH;
        sr.originalTexW = v.currentTexW;
        sr.originalTexH = v.currentTexH;
    }

    // 销毁旧的SR纹理（多级放大时）
    if (sr.srState.srTexHandle != render::INVALID_TEX) {
        render::g_backend->destroyTexture(sr.srState.srTexHandle);
    }

    // 计算SR前的可见区域
    int visX, visY, visW, visH;
    calcVisibleRegion(visX, visY, visW, visH);

    // SR纹理的像素尺寸
    int srW = result.output.cols;
    int srH = result.output.rows;

    // 保存SR前的状态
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
    sr.srState.srPixels = result.output;  // BGR uint8，用于多级SR

    // 记录可见区域在当前纹理中的UV
    sr.srState.uvX = (float)visX / v.currentTexW;
    sr.srState.uvY = (float)visY / v.currentTexH;
    sr.srState.uvW = (float)visW / v.currentTexW;
    sr.srState.uvH = (float)visH / v.currentTexH;

    // 更新viewer状态
    // 新的baseW/baseH = 可见区域对应的baseW/baseH × 4 (因为SR放大了4倍)
    float visibleBaseW = v.baseW * (float)visW / v.currentTexW;
    float visibleBaseH = v.baseH * (float)visH / v.currentTexH;
    v.baseW = visibleBaseW * g_config.srScaleFactor;
    v.baseH = visibleBaseH * g_config.srScaleFactor;

    // 新的scale = 旧scale / scaleFactor (保持显示尺寸不变)
    v.scale = v.scale / g_config.srScaleFactor;
    v.targetScale = v.scale;

    // 计算新的offset使屏幕位置不变
    // 原来可见区域中心在屏幕上的位置:
    // oldDispCenterX = screenW/2 + offsetX (这就是图像中心)
    // 区域中心相对于图像中心的偏移（屏幕像素）:
    float dispW_old = sr.srState.savedBaseW * sr.srState.savedScale;
    float dispH_old = sr.srState.savedBaseH * sr.srState.savedScale;
    // 可见区域中心在纹理中的位置
    float visCenterTexX = visX + visW * 0.5f;
    float visCenterTexY = visY + visH * 0.5f;
    // 转换为屏幕偏移（相对于图像中心）
    float regionCenterScreenX = (visCenterTexX / sr.srState.savedTexW - 0.5f) * dispW_old;
    float regionCenterScreenY = (visCenterTexY / sr.srState.savedTexH - 0.5f) * dispH_old;
    // 可见区域中心在屏幕上的绝对位置
    float screenCenterX = v.screenW * 0.5f + sr.srState.savedOffsetX + regionCenterScreenX;
    float screenCenterY = v.screenH * 0.5f + sr.srState.savedOffsetY + regionCenterScreenY;

    // 新的offset: 使新图像中心 = 可见区域中心
    v.offsetX = screenCenterX - v.screenW * 0.5f;
    v.offsetY = screenCenterY - v.screenH * 0.5f;

    // 更新纹理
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

    auto& engine = SREngine::instance();

    // 1. 检查是否有完成的SR结果
    while (engine.hasResult()) {
        SRResult result = engine.popResult();
        if (result.success) {
            applySRResult(result);
        }
    }

    // 2. 检查是否应该触发新的SR
    if (!engine.isBusy() && !engine.hasPending()) {
        if (shouldTriggerSR(curTime)) {
            auto& v = g_viewer;

            // 计算可见区域
            int visX, visY, visW, visH;
            calcVisibleRegion(visX, visY, visW, visH);

            if (visW >= 16 && visH >= 16) {
                // cacheKey: 对于多级SR，使用SR像素的唯一标识
                std::string baseKey = (sr.currentLevel > 0) 
                    ? (sr.srState.cacheKey + "_sr") 
                    : v.currentSource;
                std::string cacheKey = makeCacheKey(baseKey, visX, visY, visW, visH, sr.currentLevel);

                // 检查缓存
                const cv::Mat* cached = engine.getCached(cacheKey);
                if (cached) {
                    SRResult r;
                    r.cacheKey = cacheKey;
                    r.output = cached->clone();
                    r.outW = r.output.cols;
                    r.outH = r.output.rows;
                    r.srLevel = sr.currentLevel;
                    r.success = true;
                    applySRResult(r);
                    dbgPrint("[SR] 命中缓存: %s\n", cacheKey.c_str());
                } else {
                    // 提取区域像素
                    cv::Mat region;
                    if (sr.currentLevel > 0 && !sr.srState.srPixels.empty()) {
                        // 多级SR: 从上一级SR结果像素中提取
                        region = sr.srState.srPixels(cv::Rect(visX, visY, visW, visH)).clone();
                    } else {
                        // 一级SR: 从原始像素缓存提取
                        region = extractRegionBGR(v.currentSource, visX, visY, visW, visH);
                    }
                    if (!region.empty()) {
                        SRRequest req;
                        req.cacheKey = cacheKey;
                        req.inputRegion = region;
                        req.srLevel = sr.currentLevel;
                        req.srcX = visX;
                        req.srcY = visY;
                        req.srcW = visW;
                        req.srcH = visH;
                        req.imageSource = v.currentSource;
                        engine.submitRequest(req);
                        sr.lastInteractionTime = curTime; // 重置计时
                        dbgPrint("[SR] 提交请求: %s 区域=(%d,%d,%d,%d) 级别=%d\n",
                                 cacheKey.c_str(), visX, visY, visW, visH, sr.currentLevel);
                    } else {
                        dbgPrint("[SR] 无法提取图像区域数据\n");
                    }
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
    // 有效缩放 = scale × (scaleFactor ^ level)
    return g_viewer.scale * std::pow((float)g_config.srScaleFactor, (float)g_srManager.currentLevel);
}

#endif // ICC_HAS_OPENCV
