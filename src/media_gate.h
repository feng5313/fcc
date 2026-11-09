// ============================================================================
// media_gate.h — 前台媒体播放判定单源 (#2654风主令)
// 视频/动图播放期间前台显示+交互为最高优先级: 后台GPU物化(图集上传、mesh/morph
// 缓冲重建、shader换装)须让路或按帧小预算流式推进，不得抢占主线程帧时间。
// ============================================================================
#pragma once

#include "viewer.h"
#include "media_api.h"   // media::isPaused()（mpv 视频）

// 媒体前台期 = 视频/动图播放(粒子渲染已被 partVideoBlocked 门控暂停)
inline bool mediaForegroundBusy() {
    return g_viewer.isVideo || g_viewer.isAnimatedGif;
}

// 当前媒体的「暂停」态 — 暂停期不再有新内容帧到达，主循环节流不应再按内容fps
// 封顶（UI/交互须按刷新率重绘，前台最高优先级 #2654风主令）。各内置动画播放器
// 自有 isPaused()，视频走插件 media::isPaused()。
inline bool mediaPlaybackPaused() {
    if (g_viewer.isVideo) return media::isPaused();
    if (!g_viewer.isAnimatedGif) return false;
    if (g_viewer.gifPlayer.isLoaded())   return g_viewer.gifPlayer.isPaused();
    if (g_viewer.webpPlayer.isLoaded())  return g_viewer.webpPlayer.isPaused();
    if (g_viewer.cursorPlayer.isLoaded()) return g_viewer.cursorPlayer.isPaused();
    if (g_viewer.fcpPlayer.isLoaded())   return g_viewer.fcpPlayer.isPaused();
    if (g_viewer.webmPlayer.isLoaded())  return g_viewer.webmPlayer.isPaused();
    return false;
}
