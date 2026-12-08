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

// ---- 存量兼容逃生口(仅迁移期旧代码用; 新代码禁止经此新增耦合) ----
inline ViewerState& raw() { return g_viewer; }

} // namespace vacc
