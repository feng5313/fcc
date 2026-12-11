#pragma once
// ============================================================================
// viewer_access.h — g_viewer 访问器层(优化15: 全局耦合渐进解耦的唯一入口)
//
// 规矩(AGENTS.md): 新代码禁止新增 g_viewer 直接引用 — 读写一律经本层分域访问器。
// 行为等价: 全部 inline 直读/直写 ViewerState 字段, 零拷贝、零语义漂移。
// 迁移锚点: 某域 backing 换成 engine WorldTree 节点时只改本层实现,
//           调用点不动(试点域: cursor_cross.cpp → /world/ui/cross)。
//
// 线程: 与 g_viewer 相同(主线程为主; nav* 为插件线程写/主循环消费的原子量)。
// ============================================================================
#include "viewer.h"
#include "viewer_geom.h"
#include "watchdog.h"   // (#3335) requestExit 退出守卫(armExitGuard)

namespace vacc {

// ---- 帧几何: 值快照(帧内一致视图, 无悬垂引用; refine1 §7-5①) ----
inline ViewerFrameGeom geom() {
    const ViewerState& v = g_viewer;
    ViewerFrameGeom g;
    g.screenW = v.screenW;
    g.screenH = v.screenH;
    g.baseW = v.baseW;
    g.baseH = v.baseH;
    g.scale = v.scale;
    g.offsetX = v.offsetX;
    g.offsetY = v.offsetY;
    g.rotation = v.normRotation();
    g.flipH = v.flipHRendered();
    g.dimsLoaded = v.dimsLoaded;
    return g;
}

// ---- 脏标记(现 backing=needsUpdate; 后续映射 WorldTree 节点 dirty 传播) ----
inline void markNeedsUpdate() { g_viewer.needsUpdate = true; }
inline bool needsUpdate() { return g_viewer.needsUpdate; }

// ---- 图像源/纹理域 ----
struct SourceView {
    const std::string* path = nullptr;   // → currentSource(指针, 不拷贝不别名写)
    ImTextureID textureId = 0;
    bool dimsLoaded = false;
    int naturalW = 0, naturalH = 0;   // 原始尺寸(降采样前)
    int texW = 0, texH = 0;           // 纹理实际尺寸(降采样后)
    bool downsampled = false;
    bool animOwned = false;           // textureId 归动画播放器所有(销毁走播放器通道)
};
inline SourceView source() {
    const ViewerState& v = g_viewer;
    SourceView s;
    s.path = &v.currentSource;
    s.textureId = v.textureId;
    s.dimsLoaded = v.dimsLoaded;
    s.naturalW = v.currentNaturalW;
    s.naturalH = v.currentNaturalH;
    s.texW = v.currentTexW;
    s.texH = v.currentTexH;
    s.downsampled = v.imageDownsampled;
    s.animOwned = v.textureIsAnimOwned;
    return s;
}
// 纹理归属切换(单源: 所有权与 id 同时变更, 防半更新窗口)
inline void setTexture(ImTextureID id, bool animOwned) {
    g_viewer.textureId = id;
    g_viewer.textureIsAnimOwned = animOwned;
}

// ---- 媒体域(类型判定 + 播放器只读引用) ----
inline bool isVideo() { return g_viewer.isVideo; }
inline bool isMusic() { return g_viewer.isMusic; }
inline bool isAnimatedGif() { return g_viewer.isAnimatedGif; }
inline const GifPlayer& gif() { return g_viewer.gifPlayer; }
inline const WebpPlayer& webp() { return g_viewer.webpPlayer; }
inline const CursorPlayer& cursorAnim() { return g_viewer.cursorPlayer; }
inline const FcpAnimPlayer& fcp() { return g_viewer.fcpPlayer; }
inline const WebmPlayer& webm() { return g_viewer.webmPlayer; }
inline const FbxPlayer& fbx() { return g_viewer.fbxPlayer; }

// ---- 时钟/统计 ----
inline double now() { return g_viewer.currentTime; }
inline double fps() { return g_viewer.fps; }
inline double fpsMin() { return g_viewer.fpsMin; }
inline int frameCount() { return g_viewer.frameCount; }

// ---- 提示通道(toast / hover 单源) ----
inline void toast(const std::string& text) { g_viewer.showToast(text); }
inline void toast(const std::string& text, double duration,
                  ImU32 color = kToastColDefault, const char* tipKey = nullptr) {
    g_viewer.showToast(text, duration, color, tipKey);
}
inline void hoverTip(const std::string& text, const char* tipKey = nullptr) {
    g_viewer.showHoverTip(text, tipKey);
}
inline void hideToast() { g_viewer.hideToast(); }
inline void hideHoverTip() { g_viewer.hideHoverTip(); }

// ---- 导航(deferred: 插件线程写, 主循环帧头消费) ----
inline void navDelta(int d) { g_viewer.deferredNavigateDelta.store(d); }
inline void navAbs(int i) { g_viewer.deferredNavigateAbs.store(i); }
inline void pendingDelete(const std::string& path) { g_viewer.pendingDeletePath = path; }
inline void pendingRename(const std::string& oldPath, const std::string& stem) {
    g_viewer.pendingRenamePath = oldPath;
    g_viewer.pendingRenameStem = stem;
}

// ---- 交互态(只读) ----
inline bool isDragging() { return g_viewer.isDragging; }
inline double lastMouseX() { return g_viewer.lastMouseX; }
inline double lastMouseY() { return g_viewer.lastMouseY; }

// ---- 模式门控(只读) ----
inline bool imageHidden() { return g_viewer.imageHidden; }
inline bool residentMode() { return g_viewer.residentMode; }
inline bool pluginFullscreenUI() { return g_viewer.pluginFullscreenUI; }
inline bool shouldExit() { return g_viewer.shouldExit; }

// ============================================================================
// #3131 K后续批次(main系迁移)扩展 — 全部 inline 直读/直写, 行为与旧直引等价
// ============================================================================

// ---- 图像列表域(构建/导航/尺寸登记; 列表域自洽, 经 ImageList 自身 API) ----
inline ImageList& images() { return g_viewer.images; }
// 每图持久化旋转表(overlay 曲线编辑共用; 键=绝对路径)
inline std::unordered_map<std::string, int>& imageRotations() {
    return g_viewer.imageRotations;
}

// ---- 启动模式域 ----
inline bool embeddedDisplay() { return g_viewer.embeddedDisplay; }
inline void setEmbeddedDisplay(bool on) { g_viewer.embeddedDisplay = on; }
// 无参数启动: 内嵌图 + 驻留成对置位(单实例保护/速退门控共用)
inline void setEmbeddedStartup() {
    g_viewer.embeddedDisplay = true;
    g_viewer.residentMode = true;
}

// ---- 帧几何: 单字段直读(热路径; 快照开销可省) ----
inline float scale() { return g_viewer.scale; }
inline float targetScale() { return g_viewer.targetScale; }
inline float offsetX() { return g_viewer.offsetX; }
inline float offsetY() { return g_viewer.offsetY; }
inline float baseW() { return g_viewer.baseW; }
inline float baseH() { return g_viewer.baseH; }
inline float screenW() { return g_viewer.screenW; }
inline float screenH() { return g_viewer.screenH; }
inline int rotation() { return g_viewer.rotation; }  // 原始度数(直读语义, 未归一化)
inline bool isRotated90() { return g_viewer.isRotated90(); }
inline bool zoomAnimating() { return g_viewer.zoomAnimating; }
inline bool rotAnimating() { return g_viewer.rotAnimating; }
inline bool offsetAnimating() { return g_viewer.offsetAnimating; }
inline bool flipH() { return g_viewer.flipH; }
inline int displayMode() { return g_viewer.displayMode; }

// ---- 帧几何: 写(成组/成对语义) ----
inline void setScale(float s) { g_viewer.scale = s; }
// 当前值与动画目标成对(scale+targetScale 同值, 立即到位)
inline void setScaleBoth(float s) {
    g_viewer.scale = s;
    g_viewer.targetScale = s;
}
inline void setBaseW(float w) { g_viewer.baseW = w; }
inline void setBaseH(float h) { g_viewer.baseH = h; }
inline void setBaseSize(float w, float h) {
    g_viewer.baseW = w;
    g_viewer.baseH = h;
}
inline void setScreenSize(float w, float h) {
    g_viewer.screenW = w;
    g_viewer.screenH = h;
}
// 增量平移(拖动注入/几何自愈): 当前值先行, 目标对齐防动画拉回
inline void nudgeOffset(float dx, float dy) {
    g_viewer.offsetX += dx;
    g_viewer.offsetY += dy;
    g_viewer.targetOffsetX = g_viewer.offsetX;
    g_viewer.targetOffsetY = g_viewer.offsetY;
}
// Y 单轴自愈(音乐封面高度变化保持视中心: 仅同步 Y 目标, X 轴动画不受扰)
inline void nudgeOffsetY(float dy) {
    g_viewer.offsetY += dy;
    g_viewer.targetOffsetY = g_viewer.offsetY;
}
// 动画目标对齐当前值(装载/displayMode 切换收尾: 立即到位语义)
inline void syncAnimTargets() {
    g_viewer.targetScale = g_viewer.scale;
    g_viewer.targetOffsetX = g_viewer.offsetX;
    g_viewer.targetOffsetY = g_viewer.offsetY;
}
// 旋转增量立即生效(无动画): 归一化[0,360) + 动画目标对齐
inline void rotateImm(float delta) {
    g_viewer.rotation =
        ((int)roundf(g_viewer.rotation + delta) % 360 + 360) % 360;
    g_viewer.rotAnimTarget = (float)g_viewer.rotation;
    g_viewer.rotAnimating = false;
}
inline void setRotAnimating(bool on) { g_viewer.rotAnimating = on; }
// 基准尺寸重算(viewer 内幂等判据同图同屏跳过)
inline void calcBaseSize(int natW, int natH) { g_viewer.calcBaseSize(natW, natH); }
inline void computeFullscreenSize(float& outW, float& outH) {
    g_viewer.computeFullscreenSize(outW, outH);
}
inline void computeOriginalSize(float& outW, float& outH) {
    g_viewer.computeOriginalSize(outW, outH);
}

// ---- 纹理/尺寸域 ----
inline ImTextureID textureId() { return g_viewer.textureId; }
inline bool animOwned() { return g_viewer.textureIsAnimOwned; }
// 单写 id(归属不变的挂载/摘除; 归属切换走 setTexture 成对写)
inline void setTextureId(ImTextureID id) { g_viewer.textureId = id; }
inline bool dimsLoaded() { return g_viewer.dimsLoaded; }
inline void setDimsLoaded(bool on) { g_viewer.dimsLoaded = on; }
// 纹理尺寸三联(texW/H + downsampled; natural 由 calcBaseSize 登记)
inline void setTexDims(int w, int h, bool downsampled) {
    g_viewer.currentTexW = w;
    g_viewer.currentTexH = h;
    g_viewer.imageDownsampled = downsampled;
}
// 内容尺寸就绪成组(封面/covAnim 接管: tex+natural+downsampled+dimsLoaded)
inline void setContentDims(int texW, int texH, int natW, int natH, bool downsampled) {
    g_viewer.currentTexW = texW;
    g_viewer.currentTexH = texH;
    g_viewer.currentNaturalW = natW;
    g_viewer.currentNaturalH = natH;
    g_viewer.imageDownsampled = downsampled;
    g_viewer.dimsLoaded = true;
}
inline const std::string& currentSource() { return g_viewer.currentSource; }
inline void setSource(const std::string& path) { g_viewer.currentSource = path; }

// ---- 媒体类型写(换图/装载完成: 三态互斥成组置位) ----
inline void setMedia(bool video, bool animatedGif, bool music) {
    g_viewer.isVideo = video;
    g_viewer.isAnimatedGif = animatedGif;
    g_viewer.isMusic = music;
}

// ---- 播放器驱动(加载/帧推进写通道; 只读统计走上面的 const gif()/webp()...) ----
inline GifPlayer& gifDriver() { return g_viewer.gifPlayer; }
inline WebpPlayer& webpDriver() { return g_viewer.webpPlayer; }
inline CursorPlayer& cursorDriver() { return g_viewer.cursorPlayer; }
inline FcpAnimPlayer& fcpDriver() { return g_viewer.fcpPlayer; }
inline WebmPlayer& webmDriver() { return g_viewer.webmPlayer; }
inline FbxPlayer& fbxDriver() { return g_viewer.fbxPlayer; }
// 帧脏标(帧已变待重传纹理; 各加载完成清/帧推进置)
inline void setGifFrameDirty(bool on) { g_viewer.gifFrameDirty = on; }
inline void setWebpFrameDirty(bool on) { g_viewer.webpFrameDirty = on; }
inline void setCursorFrameDirty(bool on) { g_viewer.cursorFrameDirty = on; }
inline void setFcpFrameDirty(bool on) { g_viewer.fcpFrameDirty = on; }
inline void setWebmFrameDirty(bool on) { g_viewer.webmFrameDirty = on; }

// ---- 异步装载 pending(静态图: 路径+起始时刻, 超时兜底判定) ----
struct PendingImage {
    std::string& path;
    double& startTime;
};
inline PendingImage pendingImage() {
    return {g_viewer.pendingImagePath, g_viewer.pendingImageStartTime};
}
// 成对写(回退静态路径: 路径+起始时刻=当前时钟)
inline void setPendingImage(const std::string& path, double start) {
    g_viewer.pendingImagePath = path;
    g_viewer.pendingImageStartTime = start;
}
inline void clearPendingImage() { g_viewer.pendingImagePath.clear(); }
// 动图/模型六类(装载在飞 + 请求源; 迟到结果比对 currentSource)
struct PendingMedia {
    bool& load;
    std::string& path;
};
inline PendingMedia pendingGif() {
    return {g_viewer.pendingGifLoad, g_viewer.pendingGifPath};
}
inline PendingMedia pendingWebp() {
    return {g_viewer.pendingWebpLoad, g_viewer.pendingWebpPath};
}
inline PendingMedia pendingCursor() {
    return {g_viewer.pendingCursorLoad, g_viewer.pendingCursorPath};
}
inline PendingMedia pendingFcp() {
    return {g_viewer.pendingFcpLoad, g_viewer.pendingFcpPath};
}
inline PendingMedia pendingWebm() {
    return {g_viewer.pendingWebmLoad, g_viewer.pendingWebmPath};
}
inline PendingMedia pendingFbx() {
    return {g_viewer.pendingFbxLoad, g_viewer.pendingFbxPath};
}

// ---- 时钟/统计(写) ----
inline void setNow(double t) { g_viewer.currentTime = t; }
// 启动时刻成对(startTime+currentTime 同值; 物理 rebuild 前先落合法时钟)
inline void setStartTime(double t) {
    g_viewer.startTime = t;
    g_viewer.currentTime = t;
}
// (#3335) 退出请求: 置位同时武装看门狗退出守卫 — 非主线程调用点(watchdog
// 弹窗重启/RPC/share 接管)在主线程卡死时 shouldExit 永不被消费, 守卫兜底
// 8s 后硬终止; 主线程正常消费则 fccForceExitNow 重新按步骤续期。
inline void requestExit() {
    g_viewer.shouldExit = true;
    watchdog::armExitGuard(0, 8000);
}

// ---- 导航消费(主循环帧头; 原子exchange语义与旧直引一致) ----
inline bool navPending() {
    return g_viewer.deferredNavigateDelta.load(std::memory_order_relaxed) != 0 ||
           g_viewer.deferredNavigateAbs.load(std::memory_order_relaxed) >= 0;
}
inline int navConsumeAbs() {
    return g_viewer.deferredNavigateAbs.exchange(-1, std::memory_order_relaxed);
}
inline int navConsumeDelta() {
    return g_viewer.deferredNavigateDelta.exchange(0, std::memory_order_relaxed);
}

// ---- 信息栏/toast/hover 面板(渲染侧读 + WndProc 拖动交互写) ----
inline bool infoBarVisible() { return g_viewer.infoBarVisible; }
inline double infoBarHideTime() { return g_viewer.infoBarHideTime; }
inline void showInfoBar() { g_viewer.showInfoBar(); }
inline const std::string& toastText() { return g_viewer.toastText; }
inline const std::string& hoverTipText() { return g_viewer.hoverTipText; }
// toast 显示期(文本非空 且 未到期/挂起挽留)
inline bool toastVisible() {
    return !g_viewer.toastText.empty() &&
           (g_viewer.currentTime < g_viewer.toastHideTime || g_viewer.toastHoverHold);
}
inline bool hoverTipVisible() {
    return !g_viewer.hoverTipText.empty() &&
           (g_viewer.currentTime < g_viewer.hoverTipHideTime ||
            g_viewer.hoverTipHoverHold);
}
inline bool toastDragging() { return g_viewer.toastDragging; }
inline bool hoverTipDragging() { return g_viewer.hoverTipDragging; }
inline float toastX() { return g_viewer.toastX; }
inline float toastY() { return g_viewer.toastY; }
inline float hoverTipX() { return g_viewer.hoverTipX; }
inline float hoverTipY() { return g_viewer.hoverTipY; }
// toast 盒内按下沿: 拖动开始(按下点→锚点偏移 + 清位移)
inline void toastDragBegin(float px, float py) {
    g_viewer.toastDragging = true;
    g_viewer.toastGrabDX = g_viewer.toastX - px;
    g_viewer.toastGrabDY = g_viewer.toastY - py;
    g_viewer.toastDragMoveDist = 0;
}
inline void hoverTipDragBegin(float px, float py) {
    g_viewer.hoverTipDragging = true;
    g_viewer.hoverTipGrabDX = g_viewer.hoverTipX - px;
    g_viewer.hoverTipGrabDY = g_viewer.hoverTipY - py;
}
// toast 双击解除固定锚点: 跳回光标旁
inline void toastAnchorJump(float px, float py) {
    g_viewer.toastX = px;
    g_viewer.toastY = py;
}

// ---- 交互态(杂项读/写) ----
inline double mouseDownTime() { return g_viewer.mouseDownTime; }
inline bool mouseOnImage() { return g_viewer.mouseOnImage; }
inline void setDragging(bool on) { g_viewer.isDragging = on; }
inline void setWheelMode(WheelMode m) { g_viewer.wheelMode = m; }

// ---- 模式/杂项 ----
inline bool slideshowActive() { return g_viewer.slideshowActive; }
inline bool mediaInitialized() { return g_viewer.mediaInitialized; }
// 粒子懒加载请求(置位成组 init+面板; 消费成组清零)
inline void requestParticleInit(bool openPanel) {
    g_viewer.requestParticleInit = true;
    g_viewer.requestParticlePanel = openPanel;
}
// 消费挂起的粒子init请求; 返回false=无请求, true=已消费(openPanel出参)
inline bool consumeParticleRequest(bool& openPanel) {
    if (!g_viewer.requestParticleInit) {
        openPanel = false;
        return false;
    }
    openPanel = g_viewer.requestParticlePanel;
    g_viewer.requestParticleInit = false;
    g_viewer.requestParticlePanel = false;
    return true;
}

// ---- 脏标记(写false: 帧头消费) ----
inline void clearNeedsUpdate() { g_viewer.needsUpdate = false; }

// ---- 存量兼容逃生口(仅迁移期旧代码用; 新代码禁止经此新增耦合) ----
inline ViewerState& raw() { return g_viewer; }

} // namespace vacc
