// ============================================================================
// icc — 图像显示操作实现
// ============================================================================
#include "image_ops.h"
#include "viewer.h"
#include "config.h"
#include "curve.h"
#include "texture_cache.h"
#include "preloader.h"
#include "video_player.h"
#include "image_list.h"
#include "log.h"
#include "platform_time.h"

#ifdef ICC_HAS_OPENCV
#include "sr_manager.h"
#endif

#ifdef ICC_USE_DX11
extern "C" void dx11DestroyTexture(uint32_t);
#else
#include "imgui_impl_opengl3_loader.h"
#endif

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace fs = std::filesystem;

// 在 main 模块中声明的全局变量
extern render::Backend* g_backend;

static double getTimeNow() { return platformGetTime(); }

// ============================================================================
// 导航
// ============================================================================
void showImage(int idx) {
    auto& v = g_viewer;
    if (v.images.empty()) return;

    if (!v.pendingImagePath.empty() && idx == v.images.currentIndex()) {
        dbgPrint("[显示图片] 跳过，后台任务正在进行中 idx=%d\n", idx);
        return;
    }

    if (idx == v.images.currentIndex() && v.textureId && v.dimsLoaded) {
        if (v.fixedRotation >= 0) v.rotation = v.fixedRotation;
        else { auto it = v.imageRotations.find(v.images.source(idx)); v.rotation = (it != v.imageRotations.end()) ? it->second : 0; }
        v.rotAnimating = false;
        return;
    }

    idx = v.images.setCurrentIndex(idx);

#ifdef ICC_HAS_OPENCV
    // 图片切换时清除SR状态
    onImageChangedSR();
#endif

    if (!v.currentSource.empty()) g_prevSource = v.currentSource;
    std::string newSource = v.images.source(idx);
    g_overlay.setCurrentImage(newSource);  // 先加载元数据(旋转+曲线)到imageRotations

    // 然后再读取旋转（此时已从元数据加载）
    if (v.fixedRotation >= 0) v.rotation = v.fixedRotation;
    else {
        // normalize路径分隔符匹配overlay的key
        std::string normSrc = newSource;
        for (auto& c : normSrc) if (c == '\\') c = '/';
        auto it = v.imageRotations.find(normSrc);
        if (it != v.imageRotations.end()) v.rotation = it->second;
        else v.rotation = 0;
    }
    v.rotAnimating = false;
    dbgPrint("[显示图片] idx=%d 旋转=%.0f 映射表大小=%zu\n", idx, v.rotation, v.imageRotations.size());

    // 切换前保存当前视频播放位置
    if ((v.isVideo || v.isAnimatedGif) && v.videoPlayer && !v.currentSource.empty()) {
        double pos = v.videoPlayer->position();
        if (pos > 0) {
            v.videoPositions[v.currentSource] = pos;
            dbgPrint("[显示图片] 已保存位置 %.2f 至 %s\n", pos, v.currentSource.c_str());
        }
        v.videoPaused[v.currentSource] = v.videoPlayer->isPaused();
        v.videoPlayer->setPaused(true);
        dbgPrint("[显示图片] 已暂停视频音频 %s\n", v.currentSource.c_str());
    }

    bool isVideo = ImageList::isVideoFile(v.images.entry(idx).path);
    bool isGif = false;
    {
        std::string ext = v.images.entry(idx).path.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        isGif = (ext == ".gif");
    }

    if (isVideo || isGif) {
        if (!v.videoPlayer) {
            v.videoPlayer = new VideoPlayer();
            v.videoPlayer->setLoop(true);
            v.videoPlayer->setVolume(v.videoVolume);
            if (!v.videoPlayer->init()) {
                delete v.videoPlayer;
                v.videoPlayer = nullptr;
                v.images.entry(idx).loadFailed = true;
                dbgPrint("[显示图片] VideoPlayer 初始化失败\n");
                return;
            }
            dbgPrint("[显示图片] VideoPlayer 已初始化（持久）\n");
        }
        double startTime = -1.0;
        bool startPaused = false;
        auto it = v.videoPositions.find(newSource);
        if (it != v.videoPositions.end()) {
            startTime = it->second;
            dbgPrint("[显示图片] 续播 %s 从 %.2f\n", newSource.c_str(), startTime);
        }
        auto pit = v.videoPaused.find(newSource);
        if (pit != v.videoPaused.end()) startPaused = pit->second;

        if (!v.videoPlayer->loadFile(newSource, startTime, startPaused)) {
            v.images.entry(idx).loadFailed = true;
            dbgPrint("[显示图片] loadFile 失败: %s\n", newSource.c_str());
            return;
        }
        int w = v.currentNaturalW > 0 ? v.currentNaturalW : 1920;
        int h = v.currentNaturalH > 0 ? v.currentNaturalH : 1080;
        v.currentSource = newSource;
        v.images.setDimensions(idx, w, h);
        v.images.entry(idx).loadFailed = false;
        v.calcBaseSize(w, h);
        v.dimsLoaded = true;
        v.currentTexW = w;
        v.currentTexH = h;
        v.imageDownsampled = false;
        v.isVideo = isVideo;
        v.isAnimatedGif = isGif;
        v.needsUpdate = true;
        dbgPrint("[显示图片] 视频 loadFile: %s\n", newSource.c_str());
    } else {
        GLTexture tex = loadTexture(newSource);
        if (tex.id) {
            v.isVideo = false;
            v.isAnimatedGif = false;
            if (v.videoPlayer) v.videoPlayer->setPaused(true);
            if (v.placeholderTexId) {
#ifdef ICC_USE_DX11
                dx11DestroyTexture(v.placeholderTexId);
#else
                glDeleteTextures(1, &v.placeholderTexId);
#endif
                v.placeholderTexId = 0;
            }
            v.currentSource = newSource;
            // 使用原始尺寸（降采样前）进行 fit-to-screen 计算和信息显示
            v.images.setDimensions(idx, tex.origW, tex.origH);
            v.images.entry(idx).loadFailed = false;
            v.calcBaseSize(tex.origW, tex.origH);
            v.dimsLoaded = true;
            v.textureId = (ImTextureID)(intptr_t)tex.id;
            v.currentTexW = tex.w;
            v.currentTexH = tex.h;
            v.imageDownsampled = tex.downsampled;
            v.pendingImagePath.clear();
        } else {
            v.isVideo = false;
            v.isAnimatedGif = false;
            v.pendingImagePath = newSource;
            v.pendingImageStartTime = v.currentTime;
            v.images.entry(idx).loadFailed = false;
            enqueuePreload(newSource);
            dbgPrint("[显示图片] 挂起: %s（预加载器运行中）\n", newSource.c_str());
            return;
        }
    }

    v.targetScale = v.scale;
    v.zoomAnimating = false;
    v.needsUpdate = true;
    v.mouseWasOnImage = false;

    // 后台预加载队列
    size_t memBudget = getMemoryBudget();
    int dynPreload = (int)(memBudget / (50 * 1024 * 1024));
    if (dynPreload < 3) dynPreload = 3;
    if (dynPreload > 200) dynPreload = 200;
    auto preload = v.images.preloadOrder(dynPreload);
    for (int pidx : preload) enqueuePreload(v.images.source(pidx));

    v.showInfoBar();
}

void showImageSkipSmall(int direction) {
    if (g_viewer.images.empty()) return;
    int n = (int)g_viewer.images.size();
    int nextIdx = ((g_viewer.images.currentIndex() + direction) % n + n) % n;
    showImage(nextIdx);
}

// ============================================================================
// 缩放操作
// ============================================================================

// 缩放吸附：不跳过 100% 分辨率和全屏（长、宽分别判断）
// currentScale: 当前缩放值, desiredScale: 期望目标缩放值
// 返回：如果 currentScale→desiredScale 之间有关键缩放值则吸附到它，否则返回 desiredScale
static float snapZoomTarget(float currentScale, float desiredScale) {
    if (currentScale == desiredScale) return desiredScale;
    auto& v = g_viewer;
    if (v.baseW <= 0 || v.baseH <= 0) return desiredScale;

    // 考虑旋转：90/270 度时有效宽高互换
    float effBaseW = v.baseW, effBaseH = v.baseH;
    if ((int)std::round(v.rotation) % 180 == 90) std::swap(effBaseW, effBaseH);

    // 收集关键缩放值（排序后最多 3 个）
    float snaps[4];
    int n = 0;

    // 100% 原始分辨率（1:1 像素）: natW/baseW == natH/baseH
    if (v.currentNaturalW > 0)
        snaps[n++] = (float)v.currentNaturalW / v.baseW;

    // 全屏宽度（图片宽度 = 屏幕宽度）
    snaps[n++] = v.screenW / effBaseW;

    // 全屏高度（图片高度 = 屏幕高度）
    snaps[n++] = v.screenH / effBaseH;

    // 插入排序
    for (int i = 1; i < n; i++) {
        float key = snaps[i]; int j = i - 1;
        while (j >= 0 && snaps[j] > key) { snaps[j+1] = snaps[j]; j--; }
        snaps[j+1] = key;
    }

    const float eps = 0.001f;  // 容差：避免浮点误差导致卡住

    if (desiredScale > currentScale) {
        // 放大：找 (currentScale, desiredScale] 区间内最小的关键值
        for (int i = 0; i < n; i++) {
            if (snaps[i] > currentScale + eps && snaps[i] <= desiredScale)
                return snaps[i];
        }
    } else {
        // 缩小：找 [desiredScale, currentScale) 区间内最大的关键值
        for (int i = n - 1; i >= 0; i--) {
            if (snaps[i] < currentScale - eps && snaps[i] >= desiredScale)
                return snaps[i];
        }
    }
    return desiredScale;
}

void smoothZoomTo(float newTarget) {
    newTarget = std::clamp(newTarget, g_config.minScale, g_config.maxScale);
    newTarget = snapZoomTarget(g_viewer.scale, newTarget);
    auto& v = g_viewer;
    v.zoomAnimating = true; v.zoomAnimStartScale = v.scale; v.targetScale = newTarget;
    v.zoomAnimStartTime = getTimeNow();
    v.needsUpdate = true;
}

void applyZoomFactor(float factor) {
    auto& v = g_viewer;
    v.zoomAnimMouseX = v.screenW * 0.5 + v.offsetX;
    v.zoomAnimMouseY = v.screenH * 0.5 + v.offsetY;
    smoothZoomTo(v.scale * factor);
}

void zoomAtMouse(float factor, double mouseX, double mouseY) {
    auto& v = g_viewer;
    float rawTarget = std::clamp(v.targetScale * factor, g_config.minScale, g_config.maxScale);
    float targetScale = snapZoomTarget(v.targetScale, rawTarget);
    if (targetScale == v.targetScale) return;
    float cx = v.screenW * 0.5f, cy = v.screenH * 0.5f;
    float targetOffsetX = (float)mouseX - cx - ((float)mouseX - cx - v.offsetX) * (targetScale / v.scale);
    float targetOffsetY = (float)mouseY - cy - ((float)mouseY - cy - v.offsetY) * (targetScale / v.scale);
    v.targetScale = targetScale;
    v.zoomAnimating = true;
    v.needsUpdate = true;
    v.zoomAnimMouseX = mouseX;
    v.zoomAnimMouseY = mouseY;
    v.showInfoBar();
}

void getZoomAnchor(double& outX, double& outY) {
    auto& v = g_viewer;
    if (v.isPointOnImage((float)v.lastMouseX, (float)v.lastMouseY)) {
        outX = v.lastMouseX;
        outY = v.lastMouseY;
    } else {
        float cx, cy;
        v.imageCenter(cx, cy);
        outX = cx;
        outY = cy;
    }
}

// ============================================================================
// 旋转操作
// ============================================================================
void smoothRotateTo(float newRot) {
    auto& v = g_viewer;
    newRot = std::fmod(newRot, 360.0f);
    if (newRot < 0) newRot += 360;
    float diff = newRot - fmodf(v.rotation, 360.0f);
    if (diff > 180) diff -= 360;
    else if (diff <= -180) diff += 360;
    v.rotAnimTarget = v.rotation + diff;
    v.rotAnimStartRot = v.rotation;
    v.rotAnimStartTime = getTimeNow();
    v.rotAnimating = true;
    v.needsUpdate = true;
}

void rotateBy90(float delta) {
    auto& v = g_viewer;
    float snapped = std::round(v.rotation / 90.0f) * 90.0f;
    v.rotAnimStartRot = snapped;
    v.rotAnimTarget = snapped + delta;
    v.rotAnimStartTime = getTimeNow();
    v.rotAnimating = true;
    v.needsUpdate = true;
}

// ============================================================================
// 滚轮模式切换
// ============================================================================
void toggleWheelMode() {
    auto& v = g_viewer;
    v.wheelMode = (v.wheelMode == WheelMode::Zoom) ? WheelMode::Switch : WheelMode::Zoom;
    v.showToast(v.wheelMode == WheelMode::Zoom ? "滚轮: 缩放" : "滚轮: 切换");
    v.needsUpdate = true;
}
