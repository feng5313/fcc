#pragma once
// (#2876) hover 提示实现改用 toast 面板（风主令）：在 hover 触发时鼠标旁弹出、
// 显示后不跟随鼠标、可拖动、带「不再提示」超链接按钮、可在设置「提示引导」
// 开关。悬停期间同文本逐帧刷新仅延长时长；离开 hover 目标不立刻消失，按
// 「弹出提示时长」定时消失。
#include "config.h"
#include "viewer_access.h"   // #3117: hover 提示经 vacc 访问器(禁 g_viewer 直接引用)
#include <cstdarg>
#include <cstdio>

inline void uiTip(const char* fmt, ...) IM_FMTLIST(1);   // #2833：IM_FMTLIST 仅接受 1 参，多传触发 C4002
inline void uiTip(const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    vacc::hoverTip(buf);
}

// (#2893) 动态文本 hover 提示（wish 计数/keybind 冲突描述/图层名等拼接内容
// 每次变化）专用: tipKey=稳定身份键, 点击「不再提示」按类别屏蔽而非按全文
// （全文哈希会随内容漂移导致屏蔽失效反复弹）。静态文本用 uiTip 即可。
inline void uiTipKey(const char* tipKey, const char* fmt, ...) IM_FMTLIST(2);
inline void uiTipKey(const char* tipKey, const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    vacc::hoverTip(buf, tipKey);
}
