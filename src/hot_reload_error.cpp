// ============================================================================
// hot_reload_error.cpp — #8986(风主) 热重载报错独立窗口 实现
//
// 布局参考性能面板(softbody_render.cpp drawPerfPanel): 独立顶层窗口(标题栏
// 可拖拽/右下角可缩放), 弹出时定位贴图片左侧(右缘=图左-8px, 垂直居中, 屏幕
// 钳制≥4px), 尺寸自适应内容(上限参考图片高度); SetNextWindowSizeConstraints
// 限定用户缩放范围。
// 文本框: InputTextMultiline+ReadOnly(鼠标框选复制/Ctrl+C), 不折行(保持编译器
// 错误行结构), 内容超出自动滚动条; 追加报错自动滚到最新尾部(#2027, 机制见
// renderErrorWindow滚动时序注释)。
// 多次报错追加尾部不覆盖; "清除"清空文本(窗口保持), "关闭"仅关窗(内容保留,
// 再报错时重新弹出继续追加)。
// 命中区无需注册: updateWindowHitRegion 自动并入所有顶层 ImGui 窗口。
// #9097(风主): 窗口激活态(焦点=本窗/子窗/右键菜单)下 Ctrl+C/Ctrl+A 不透传
// 全局keybind — input_handler键盘路径拦截后调用 isErrorWindowFocused/
// copyShortcut/selectAllShortcut 实际执行复制/全选报错文本。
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
bool s_scrollBottom = false;   // #2027 追加: 待滚动到底部(追加帧置位, 当帧武装)
bool s_scrollArmNext = false;  // #2027 已武装: 下一渲染帧对multiline子窗口应用
                               // SetNextWindowScroll(时序见renderErrorWindow注释)

// #9078: 主线程记录最近一帧窗口rect(渲染写/processMouse读, 无需mutex)
float s_rectL = 0, s_rectT = 0, s_rectR = -1, s_rectB = -1;

// #9097: 最近一帧窗口激活态(ImGui焦点窗口=本窗或其子窗, 或本窗右键菜单打开)。
// 渲染帧写(input_handler键盘路径读, 均主线程, 无需mutex)。
bool s_focused = false;
// #9097: Ctrl+A 延迟全选: 文本框未激活时先经 ActivateItemByID 排队激活
// (下一帧生效), 激活当帧在 renderErrorWindow 内补 SelectAll(multiline激活
// 不自动全选)。
bool s_selectAllPending = false;
// 文本框渲染缓冲与选区快照(原renderErrorWindow内static提升: copyShortcut共用;
// 仅主线程读写 — renderErrorWindow/render与processKeyboard同为主线程)
std::string s_widget;
unsigned s_widgetVer = 0;
std::string s_selText;
bool s_hasSel = false;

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
        s_focused = false;   // #9097: 焦点态失效
        s_selectAllPending = false;   // #9097: 丢弃未消费的全选请求
        return;
    }
    // #2027: 追加当帧只武装不滚动 — multiline子窗口Begin期ScrollMax按上一帧
    // ContentSize钳制, 当帧应用会被钳到旧内容底(最新报错在视口外)。滚动推迟
    // 到下一渲染帧应用(此时ContentSize已含新文本); 按需渲染模式补一次唤醒
    // 保证武装帧之后还有一个渲染帧让滚动真正生效。
    if (scrollBottom) {
        s_scrollArmNext = true;
        wakeRender();
    }

    auto& v = g_viewer;
    ImGuiIO& io = ImGui::GetIO();

    // 文本框渲染缓冲(ReadOnly不回写, 每版本变更同步; 同settings_ui ##apiRef)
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
    // #9097: 记录激活态 — 焦点窗口为本窗或其子窗(点击文本框/按钮/标题栏、
    // 滚轮滚动都会 FocusWindow); 右键菜单popup打开期间焦点移至popup, 按PopupId
    // 判定菜单归属本窗, 视同激活(菜单内Ctrl+C/Ctrl+A同样不应透传)。
    {
        s_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        if (!s_focused) {
            ImGuiWindow* win = ImGui::GetCurrentWindow();
            const ImGuiID ctxMenuId = win->GetID("##hot_reload_err_ctx");
            for (const ImGuiPopupData& p : GImGui->OpenPopupStack)
                if (p.PopupId == ctxMenuId) {
                    s_focused = true;
                    break;
                }
        }
    }
    if (!pOpen) {
        std::lock_guard<std::mutex> lk(s_mtx);
        s_open = false;
        s_rectR = -1;
        s_focused = false;
        s_selectAllPending = false;
        s_scrollArmNext = false;   // #2027: 丢弃未消费的滚动请求(再报错会重新武装)
    }

    // ---- 只读文本框: 鼠标框选复制/Ctrl+C, 不折行, 自动滚动条 ----
    // #2027 滚动应用帧(追加的下一渲染帧): SetNextWindowScroll作用于multiline
    // 内部子窗口(InputTextEx BeginChildEx的下一次Begin)。此时子窗口ContentSize
    // 已是上一渲染帧EndChild提交的新文本 → Begin期钳制命中真实底部。父窗口
    // 被裁剪(SkipItems)时不消费武装标记, 标记保留待可见帧重试(multiline自身
    // 高度≥80 < 窗口最小高500, 父窗口渲染时子窗口恒不被裁剪)。
    bool scrollApply = false;
    // !scrollBottom: 追加当帧本函数上方刚置位武装标记, 同帧应用会退回旧内容
    // 钳制问题 — 追加帧跳过应用, 留给下一帧(届时scrollBottom已消费)
    if (s_scrollArmNext && !scrollBottom &&
        !ImGui::GetCurrentWindow()->SkipItems) {
        scrollApply = true;
        float textH = ImGui::GetContentRegionAvail().y - btnRowH;
        float target = std::max(0.0f, nLines * lineH + st.FramePadding.y * 2.0f -
                                          textH);
        ImGui::SetNextWindowScroll(ImVec2(-1.0f, target));
    }
    float boxH = ImGui::GetContentRegionAvail().y - btnRowH;
    // buf_size传size()+1(c_str()保证\0容量位): ReadOnly不回写, 但#2027激活态
    // 追加刷新走ReloadUserBuf路径, imgui断言要求buf_size≥len+1
    ImGui::InputTextMultiline(
        "##hot_reload_err_text",
        const_cast<char*>(s_widget.empty() ? "" : s_widget.c_str()),
        s_widget.size() + 1, ImVec2(-FLT_MIN, std::max(boxH, dpi(80.0f))),
        ImGuiInputTextFlags_ReadOnly);
    const ImGuiID textId = ImGui::GetItemID();   // multiline item id

    // #2027: 消费武装标记 — 本帧子窗口已按新内容Begin+End(下一帧ContentSize
    // 即本帧内容, 上面的scroll目标在下一Begin钳制后=真实底部); 按需渲染补
    // 一次唤醒保证该生效帧被绘制。
    if (scrollApply) {
        s_scrollArmNext = false;
        wakeRender();
    }
    // #2027: 激活态追加刷新 — 文本框激活中imgui渲染state->TextA激活快照,
    // 外部s_widget变更不自动同步(ReadOnly不回写也无重载触发)。追加时主动
    // 重载用户缓冲+光标移尾+CursorFollow(下一帧视图钉住新文本底), 与上面
    // SetNextWindowScroll双路径互为冗余。
    if (scrollBottom && ImGui::GetActiveID() == textId) {
        ImGuiInputTextState* ist = ImGui::GetInputTextState(textId);
        if (ist) {
            ist->ReloadUserBufAndMoveToEnd();
            ist->CursorFollow = true;
        }
    }

    // ---- #9097: Ctrl+A 延迟全选状态机 — 文本框未激活时先 ActivateItemByID
    // 排队激活(下一帧生效, imgui multiline激活不自动全选); 已激活/激活当帧直接
    // SelectAll(镜像 imgui is_select_all 分支: SelectAll+CursorFollow) ----
    if (s_selectAllPending && !ImGui::GetCurrentWindow()->SkipItems) {
        ImGuiInputTextState* ist = ImGui::GetInputTextState(textId);
        if (ist && ImGui::GetActiveID() == textId) {
            ist->SelectAll();
            ist->CursorFollow = true;
            s_selectAllPending = false;
        } else {
            ImGui::ActivateItemByID(textId);
        }
    }

    // ---- 选区快照(#8987): widget激活时逐帧记下框选文本(字节偏移对s_widget
    // 有效, TextLen==size校验防追加竞态), 供右键菜单"复制"与追加语义解耦 ----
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
        // 全选(#9097统一路径): 激活态直接全选; 未激活(纯右键不激活InputText,
        // 或popup已改变ActiveId)排队下一帧激活后全选 — 菜单全选不再要求先点过文本框
        if (ImGui::MenuItem(_("全选"), "Ctrl+A", false, true)) {
            ImGuiInputTextState* istNow = ImGui::GetInputTextState(textId);
            if (istNow && ImGui::GetActiveID() == textId) {
                istNow->SelectAll();
            } else {
                s_selectAllPending = true;   // renderErrorWindow状态机消费
            }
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
            s_focused = false;
            s_selectAllPending = false;
            s_scrollArmNext = false;   // #2027: 丢弃未消费的滚动请求(再报错会重新武装)
        }
    }

    ImGui::End();
}

// ---- #9097(风主): 报错窗口激活态快捷键 — Ctrl+C/Ctrl+A不透传全局keybind ----

bool isErrorWindowFocused() {
    return s_open && s_focused;
}

// Ctrl+C: 实际复制报错文本(与右键菜单"复制"同语义 — 有选区复制选区, 无选区
// 复制全部)。选区快照来自上一渲染帧(processKeyboard在渲染前执行, 最多滞后
// 一帧; 文本框激活且有选区时imgui渲染期还会以实时选区再复制一次, 结果一致)。
void copyShortcut() {
    std::string cp = s_hasSel ? s_selText : s_widget;
    if (cp.empty())
        return;
    ImGui::SetClipboardText(cp.c_str());
    dbgPrint("[hot-reload] 报错窗口Ctrl+C: 复制%zu字节(%s)\n", cp.size(),
             s_hasSel ? "选区" : "全部文本");
}

// Ctrl+A: 实际全选报错文本 — 文本框未激活时下一帧先激活再全选(s_selectAllPending
// 状态机); 唤醒渲染帧以处理排队激活与选区可视化。
void selectAllShortcut() {
    s_selectAllPending = true;
    wakeRender();
}

}  // namespace hotreload
