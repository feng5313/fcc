// ============================================================================
// toast 提示「不再提示」(#2836)
//
// 所有 toast（viewer.showToast → renderer 前景绘制）尾部附带小一号蓝色
// 链接文字（i18n「不再提示」）。点击链接 → 以提示文本哈希（FNV-1a 64）
// 为身份记入 fcc.json dismissedTips，此后该 toast 不再弹出。
// toast 非 ImGui 窗口（ForegroundDrawList 自绘），点击本会穿透到底层
// UI — 链接命中判定在 WndProc 消息层完成并吞掉消息（main_dx11.cpp）。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

// 提示文本身份哈希（FNV-1a 64bit）。toast 文本即身份：文本变化视为新提示。
uint64_t tipTextHash(const char* s, size_t len);

// 主线程 settingsInit() 末尾调用一次：从 s_userSettings 快照 dismissedTips。
// 此后任意线程（lua worker 的 fcc.show_toast 等）经 tipDismissed() 只读
// 快照，避免跨线程触碰 nlohmann json。
void tipDismissInit();

// 该提示是否已被用户「不再提示」屏蔽（线程安全）
bool tipDismissed(uint64_t h);

// 屏蔽该提示并持久化（主线程调用：WndProc 点击命中路径）
void tipDismiss(uint64_t h);

// renderer 每帧登记当前 toast 链接矩形（客户区屏幕坐标）
struct TipLinkRect {
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    bool valid = false;
    bool hovered = false;   // 本帧鼠标是否悬停链接（WM_SETCURSOR 手型用）
    uint64_t hash = 0;      // 命中时要屏蔽的提示身份
};
void tipToastLinkRectSet(const TipLinkRect& r);

// 当前链接是否被鼠标悬停（renderer 每帧写入的缓存，线程安全）
bool tipToastLinkHovered();

// WndProc WM_LBUTTONDOWN 调用：命中当前链接 → 屏蔽 + 清矩形 + 返回 true
// （调用方吞掉消息，不落入 ImGui/底层 UI；调用方负责隐藏当前 toast）
bool tipToastLinkClickHit(float mx, float my);
