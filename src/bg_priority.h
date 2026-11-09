// ============================================================================
// bg_priority.h — 后台工作线程优先级降档 (#2654风主令)
// 前台显示与交互为最高优先级: 后台生成/编译/解析线程不得与视频解码线程
// (mpv内部=Normal)同级别抢CPU。实测掉帧窗(播放第9-12s)尖峰归属=主线程粒子
// GPU物化(ptex图集大槽上传 part≈22ms / mesh库VB重建 3d≈23ms + 驱动串行等待
// 其它≈74-186ms → Present节奏掉到23fps); 运行期无Perlin生成/shader编译
// (安装期已完成), 后台线程CPU抢占只是次要因素。
// ============================================================================
#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

// 当前线程降为 BELOW_NORMAL( preemptive让路Normal前台线程; 高于IDLE保推进)
inline void setBgThreadPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}
