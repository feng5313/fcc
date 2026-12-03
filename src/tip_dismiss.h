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
#include <string>
#include <vector>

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

// ---- (#2860) 已知 toast 清单：设置面板「提示引导」勾选框数据源 ----
// showToast 调用过（含已被屏蔽）的提示文本 + 哈希，持久化 fcc.json
// knownTips，供常规标签页逐条勾选（勾选=弹出；取消勾选=「不再提示」）。
struct TipKnownEntry {
    uint64_t hash = 0;
    std::string text;
    // (#2893) text 为 i18n 源串 key（动态类 toast 的稳定身份键短语）→ 面板
    // 渲染时经 _() 翻译显示（语言切换实时生效）；false=显示文本快照（静态
    // 类 toast 传入的已翻译全文），按原文显示。
    bool i18nKey = false;
};

// showToast 任意路径（含 lua worker/插件线程）调用：登记提示进已知清单
// （被屏蔽的也登记，供设置面板重新勾选启用）。identity=提示身份哈希
// （#2893: 动态文本 toast 传稳定 tipKey 的哈希, 身份不再随文本内容漂移;
// 静态文本=全文哈希）; displayText=设置面板显示文本（i18nKey=true 时为
// i18n 源串 key, 渲染时经 _() 翻译）。只进内存；落盘由主线程
// tipKnownFlush() 经 settingsTick 节流完成。
void tipKnownRegister(uint64_t identity, const char* displayText,
                      bool i18nKey);

// 主线程（settingsTick 节流）：有新登记 → 写 fcc.json knownTips（置脏）
void tipKnownFlush();

// 主线程（设置面板渲染）：已知清单快照（首次出现顺序）+ dismissed 中
// 已无文本的遗留哈希（text 为空，UI 显示占位行）
std::vector<TipKnownEntry> tipKnownList();

// 解除屏蔽并持久化（主线程调用：设置面板重新勾选恢复弹出）
void tipUndismiss(uint64_t h);

// 全选：全部恢复弹出（主线程调用：设置面板「全选」按钮）
void tipUndismissAll();

// 反选：反转全部已知提示（含遗留屏蔽哈希）的屏蔽状态（主线程：
// 设置面板「反选」按钮）
void tipToggleAll();

// 清除：清空已知清单 + 屏蔽集合，全部提示恢复显示（主线程：
// 设置面板「清除」按钮）
void tipKnownClear();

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

// ---- (#2998) toast/hover 提示面板右上角红叉关闭按钮 ----
// 单槽登记范式同 TipLinkRect（同一时刻仅当前显示的面板登记）：
// renderer 每帧登记实测矩形 → WndProc WM_LBUTTONDOWN 命中 → 隐藏当前
// 提示（调用方负责，未显示侧为无操作）+ 吞掉消息。
struct TipCloseRect {
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    bool valid = false;
    bool hovered = false;   // 本帧鼠标是否悬停红叉（WM_SETCURSOR 手型用）
};
void tipToastCloseRectSet(const TipCloseRect& r);

// 当前红叉是否被鼠标悬停（renderer 每帧写入的缓存，线程安全）
bool tipToastCloseHovered();

// WndProc WM_LBUTTONDOWN 调用：命中红叉 → 清矩形 + 返回 true
// （调用方吞掉消息并隐藏当前提示面板）
bool tipToastCloseClickHit(float mx, float my);
