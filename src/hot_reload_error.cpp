// ============================================================================
// hot_reload_error.cpp — #8986(风主) 热重载报错独立窗口 实现
//
// 布局参考性能面板(softbody_render.cpp drawPerfPanel): 独立顶层窗口(标题栏
// 可拖拽/右下角可缩放), 弹出时定位贴图片左侧(右缘=图左-8px, 垂直居中, 屏幕
// 钳制≥4px), 尺寸自适应内容(上限参考图片高度); SetNextWindowSizeConstraints
// 限定用户缩放范围。
// 文本框: InputTextMultiline+ReadOnly(鼠标框选复制/Ctrl+C), 不折行(保持编译器
// 错误行结构), 内容超出自动滚动条; 追加报错经SetNextWindowScroll滚到底部
// (作用于multiline内部子窗口)。
// 多次报错追加尾部不覆盖; "清除"清空文本(窗口保持), "关闭"仅关窗(内容保留,
// 再报错时重新弹出继续追加)。
// 命中区无需注册: updateWindowHitRegion 自动并入所有顶层 ImGui 窗口。
// ============================================================================
#include "hot_reload_error.h"

#include "i18n.h"
#include "imgui.h"
#include "imgui_internal.h"  // GetCurrentWindow()->SkipItems (滚动flag守卫)
#include "log.h"
#include "main_dispatch.h"   // fcc::mainThreadPost / onMainThread
#include "viewer.h"          // g_viewer (displayQuadAABB / needsUpdate)

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "platform_win32.h"  // dpi()
#else
// GL参考构建无platform_win32: dpi恒等(与platform_win32.h非WIN32分支一致)
static float dpi(float px) { return px; }
#endif

namespace hotreload {
namespace {

constexpr size_t kEntryMax = 16384;   // 单条错误上限
constexpr size_t kTotalMax = 65536;   // 累计文本上限(超出裁掉最旧部分)

// ---- 状态(跨线程: reportError任意线程 / 渲染主线程) ----
std::mutex s_mtx;
bool s_open = false;
std::string s_buf;         // 累计报错文本(多条以空行分隔)
unsigned s_version = 0;    // 变更版本(渲染端同步文本框缓冲)
bool s_snapNext = false;   // (重新)弹出: 定位图片左侧+尺寸自适应
bool s_scrollBottom = false;   // 追加: 文本框滚动到底部

// #9078: 主线程记录最近一帧窗口rect(渲染写/processMouse读, 无需mutex)
float s_rectL = 0, s_rectT = 0, s_rectR = -1, s_rectB = -1;

std::string localTimeStr() {
    char t[32] = "??:??:??";
    std::time_t now = std::time(nullptr);
    struct tm lt;
#ifdef _WIN32
    if (localtime_s(&lt, &now) == 0)
#else
    if (localtime_r(&now, &lt) != nullptr)
#endif
        snprintf(t, sizeof(t), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min,
                 lt.tm_sec);
    return t;
}

}  // namespace

// (锁内)追加一条entry+裁剪+滚动标记。popup=是否在窗口关闭时重新弹出定位。
static void appendEntryLocked(const std::string& title, const std::string& text,
                              bool popup) {
    std::string entry = "── " + localTimeStr() + " " + title + " ──\n" +
                        (text.empty() ? "(无错误详情)" : text);
    if (entry.size() > kEntryMax) entry.resize(kEntryMax);
    if (!s_buf.empty()) s_buf += "\n\n";
    s_buf += entry;
    // 超总量: 从头裁到空行边界(保整条, 去最旧)
    if (s_buf.size() > kTotalMax) {
        size_t keep = kTotalMax - kEntryMax;
        size_t cut = s_buf.find("\n\n", keep);
        if (cut != std::string::npos) cut += 2;
        else cut = keep;
        s_buf.erase(0, cut);
    }
    if (popup && !s_open) s_snapNext = true;   // 关闭状态→重新弹出并定位
    if (popup) s_open = true;
    s_scrollBottom = true;
    s_version++;
}

// (锁外公共尾部)唤醒渲染帧
static void wakeRender() {
    auto wake = [] { g_viewer.needsUpdate = true; };
    if (fcc::onMainThread()) wake();
    else fcc::mainThreadPost(wake);
}

void reportError(const std::string& title, const std::string& text) {
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        appendEntryLocked(title, text, true);
    }
    dbgPrint("[hot-reload] 报错窗口追加: %s (%zu字节)\n",
             title.c_str(), text.size());
    wakeRender();
}

// #1958: 成功状态报告 — 仅窗口已打开时追加(修复闭环: 失败→修复→成功可见),
// 关闭状态静默丢弃(成功不主动弹窗)。
bool reportInfo(const std::string& title, const std::string& text) {
    bool appended;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        appended = s_open;
        if (appended) appendEntryLocked(title, text, false);
    }
    if (appended) {
        dbgPrint("[hot-reload] 报错窗口追加(状态): %s (%zu字节)\n",
                 title.c_str(), text.size());
        wakeRender();
    } else {
        dbgPrint("[hot-reload] 状态报告丢弃(窗口未开): %s\n", title.c_str());
    }
    return appended;
}

bool isErrorWindowOpen() {
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_open;
}

bool isPointOnWindow(float x, float y) {
    return s_rectR >= s_rectL && x >= s_rectL && x <= s_rectR && y >= s_rectT &&
           y <= s_rectB;
}

void renderErrorWindow() {
    bool open, snap, scrollBottom;
    unsigned version;
    std::string text;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        open = s_open;
        snap = s_snapNext;
        s_snapNext = false;
        scrollBottom = s_scrollBottom;
        s_scrollBottom = false;
        version = s_version;
        text = s_buf;
    }
    if (!open) {
        s_rectR = -1;   // #9078: 窗口关闭, rect失效
        return;
    }

    auto& v = g_viewer;
    ImGuiIO& io = ImGui::GetIO();

    // 文本框渲染缓冲(ReadOnly不回写, 每版本变更同步; 同settings_ui ##apiRef)
    static std::string s_widget;
    static unsigned s_widgetVer = 0;
    if (s_widgetVer != version) {
        s_widget = text;
        s_widgetVer = version;
    }

    int nLines = 1;
    for (char c : s_widget)
        if (c == '\n') nLines++;

    const ImGuiStyle& st = ImGui::GetStyle();
    float lineH = ImGui::GetTextLineHeight();
    float btnRowH = ImGui::GetFrameHeightWithSpacing() + st.ItemSpacing.y;

    // ---- 弹出定位: 贴图片左侧(垂直居中), 尺寸自适应内容(参考性能面板) ----
    // 高度最少dpi(500)(风主要求): 内容少也保持可框选复制的大文本区
    const float kMinH = dpi(500.0f);
    if (snap) {
        float w = dpi(560.0f);
        if (w > io.DisplaySize.x * 0.92f) w = io.DisplaySize.x * 0.92f;

        float imgX, imgY, imgW, imgH;
        v.displayQuadAABB(imgX, imgY, imgW, imgH);

        float maxH = io.DisplaySize.y * 0.8f;
        if (imgW > 0 && imgH > 0) maxH = std::min(maxH, imgH);
        maxH = std::max(maxH, kMinH);   // 防clamp(min>max)UB: 图过矮时保最小高
        float h = std::clamp(
            st.WindowPadding.y * 2.0f + nLines * lineH + st.FramePadding.y +
                btnRowH,
            kMinH, maxH);

        float x, y;
        if (imgW > 0 && imgH > 0) {
            x = imgX - w - 8.0f;
            y = imgY + imgH * 0.5f - h * 0.5f;
        } else {   // 无图片回退屏幕中心
            x = io.DisplaySize.x * 0.5f - w * 0.5f;
            y = io.DisplaySize.y * 0.5f - h * 0.5f;
        }
        x = std::clamp(x, 4.0f, std::max(4.0f, io.DisplaySize.x - w - 4.0f));
        y = std::clamp(y, 4.0f, std::max(4.0f, io.DisplaySize.y - h - 4.0f));

        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    }
    // 用户可自由拖拽/缩放(性能面板式独立窗口), 限定缩放范围(高最少500)
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(dpi(360.0f), kMinH),
        ImVec2(dpi(1000.0f), io.DisplaySize.y * 0.9f));

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoFocusOnAppearing;
    char titleBuf[128];
    snprintf(titleBuf, sizeof(titleBuf), "%s###HotReloadErr",
             _("热重载报错"));
    bool pOpen = true;
    ImGui::Begin(titleBuf, &pOpen, flags);
    {   // #9078: 记录窗口rect(供processMouse矩形级图片交互抑制)
        ImVec2 wp = ImGui::GetWindowPos();
        ImVec2 ws = ImGui::GetWindowSize();
        s_rectL = wp.x;
        s_rectT = wp.y;
        s_rectR = wp.x + ws.x;
        s_rectB = wp.y + ws.y;
    }
    if (!pOpen) {
        std::lock_guard<std::mutex> lk(s_mtx);
        s_open = false;
        s_rectR = -1;
    }

    // ---- 只读文本框: 鼠标框选复制/Ctrl+C, 不折行, 自动滚动条 ----
    // 追加时滚到底部: SetNextWindowScroll作用于multiline内部子窗口
    // (InputTextEx BeginChildEx的下一次Begin)。窗口被裁剪(SkipItems)时
    // 内部子窗口不会创建, flag残留会误滚下一帧窗口 → 加守卫跳过。
    if (scrollBottom && !ImGui::GetCurrentWindow()->SkipItems) {
        float textH = ImGui::GetContentRegionAvail().y - btnRowH;
        float target = std::max(0.0f, nLines * lineH + st.FramePadding.y * 2.0f -
                                          textH);
        ImGui::SetNextWindowScroll(ImVec2(-1.0f, target));
    }
    float boxH = ImGui::GetContentRegionAvail().y - btnRowH;
    ImGui::InputTextMultiline(
        "##hot_reload_err_text",
        const_cast<char*>(s_widget.empty() ? "" : s_widget.c_str()),
        s_widget.size(), ImVec2(-FLT_MIN, std::max(boxH, dpi(80.0f))),
        ImGuiInputTextFlags_ReadOnly);
    const ImGuiID textId = ImGui::GetItemID();   // multiline item id

    // ---- 选区快照(#8987): widget激活时逐帧记下框选文本(字节偏移对s_widget
    // 有效, TextLen==size校验防追加竞态), 供右键菜单"复制"与追加语义解耦 ----
    static std::string s_selText;
    static bool s_hasSel = false;
    {
        ImGuiInputTextState* ist = ImGui::GetInputTextState(textId);
        if (ist && ist->TextLen == (int)s_widget.size() &&
            ist->HasSelection()) {
            int s0 = ist->GetSelectionStart(), s1 = ist->GetSelectionEnd();
            if (s0 > s1) std::swap(s0, s1);
            if (s0 >= 0 && s1 <= (int)s_widget.size()) {
                s_selText = s_widget.substr((size_t)s0, (size_t)(s1 - s0));
                s_hasSel = true;
            }
        } else {
            s_hasSel = false;
        }
    }

    // ---- 文本框独立右键菜单(#8987): 复制/清除/全选 (不泄漏到图片右键菜单;
    // 图片侧由input_handler在窗口打开期间整体抑制) ----
    if (ImGui::BeginPopupContextItem("##hot_reload_err_ctx")) {
        if (ImGui::MenuItem(_("复制"), "Ctrl+C", false, true)) {
            std::string cp = s_hasSel ? s_selText : s_widget;
            if (!cp.empty()) ImGui::SetClipboardText(cp.c_str());
        }
        if (ImGui::MenuItem(_("清除"), nullptr, false, true)) {
            {
                std::lock_guard<std::mutex> lk(s_mtx);
                s_buf.clear();
                s_version++;
            }
            s_widget.clear();
            s_widgetVer = version;
            s_hasSel = false;
        }
        // 全选需widget处于激活态(左键点过文本框; 纯右键不激活InputText);
        // 菜单内重查state(popup可能已改变ActiveId)
        ImGuiInputTextState* istNow = ImGui::GetInputTextState(textId);
        if (ImGui::MenuItem(_("全选"), "Ctrl+A", false, istNow != nullptr)) {
            istNow->SelectAll();
        }
        ImGui::EndPopup();
    }

    // ---- 按钮行(#9078居中): 清除(清空文本) / 关闭(关窗保留内容) ----
    {
        const float bw = dpi(90.0f);
        float avail = ImGui::GetContentRegionAvail().x;
        float total = bw * 2.0f + st.ItemSpacing.x;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                             std::max(0.0f, (avail - total) * 0.5f));
        if (ImGui::Button(_("清除"), ImVec2(bw, 0))) {
            std::lock_guard<std::mutex> lk(s_mtx);
            s_buf.clear();
            s_version++;
        }
        ImGui::SameLine();
        if (ImGui::Button(_("关闭"), ImVec2(bw, 0))) {
            std::lock_guard<std::mutex> lk(s_mtx);
            s_open = false;
            s_rectR = -1;
        }
    }

    ImGui::End();
}

}  // namespace hotreload
