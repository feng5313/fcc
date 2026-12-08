// ============================================================================
// media_gate.h — 前台媒体播放判定单源 (#2654风主令)
// 视频/动图播放期间前台显示+交互为最高优先级: 后台GPU物化(图集上传、mesh/morph
// 缓冲重建、shader换装)须让路或按帧小预算流式推进，不得抢占主线程帧时间。
// #3117: 媒体态经 vacc 访问器读取(新代码禁 g_viewer 直接引用)。
// ============================================================================
#pragma once

#include "viewer_access.h"   // 媒体类型判定 + 播放器只读引用
#include "media_api.h"       // media::isPaused()（mpv 视频）

// 媒体前台期 = 视频/动图播放(粒子渲染已被 partVideoBlocked 门控暂停)
inline bool mediaForegroundBusy() {
    return vacc::isVideo() || vacc::isAnimatedGif();
}

// 当前媒体的「暂停」态 — 暂停期不再有新内容帧到达，主循环节流不应再按内容fps
// 封顶（UI/交互须按刷新率重绘，前台最高优先级 #2654风主令）。各内置动画播放器
// 自有 isPaused()，视频走插件 media::isPaused()。
inline bool mediaPlaybackPaused() {
    if (vacc::isVideo()) return media::isPaused();
    if (!vacc::isAnimatedGif()) return false;
    if (vacc::gif().isLoaded())        return vacc::gif().isPaused();
    if (vacc::webp().isLoaded())       return vacc::webp().isPaused();
    if (vacc::cursorAnim().isLoaded()) return vacc::cursorAnim().isPaused();
    if (vacc::fcp().isLoaded())        return vacc::fcp().isPaused();
    if (vacc::webm().isLoaded())       return vacc::webm().isPaused();
    return false;
}
