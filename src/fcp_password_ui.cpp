// ============================================================================
// fcp_password_ui.cpp — (#3038) 共享密码框实现
// (#3036风主令#15432/#15434) 项目窗口惯例: 标准标题栏(可拖动+X关闭),
// 同 settings/hotreload_error 等既有窗口。X/Esc/取消按钮 = cancelled
// (一次性标志, renderer 收割: 看图与编辑载入 gate 型=退出程序, 保存
// 校验型=仅弃本次保存)。锁定态窗口区域(platform_win32 updateWindowHitRegion)
// 裁剪到密码框矩形, 区域外鼠标穿透桌面 — 不独占。
// OK点击=同步派生校验(Argon2id ~0.2-0.5s一次UI顿, 与打开大文件同量级);
// 失败保留显示错误供重试。
// ============================================================================
#include "fcp_password_ui.h"
#include "fcp_crypto.h"
#include "i18n.h"
#include "log.h"      // LOGD: 弹框/解锁可观测(E2E冒烟断言点)
#include "ui_theme.h" // mpPopupBg系色 + uiPx 面板缩放(fcc面板风格)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "imgui.h"
#include "ui_tooltip.h"   // uiTip悬浮提示

#include <cstring>
#include <algorithm>   // std::clamp

namespace fcpui {
namespace {

struct State {
    bool active = false;
    PwdMode mode = PwdMode::Unlock;
    std::string path;        // 加密会话路径(真实路径, 不含#pN)
    std::string titleKey;    // 标题i18n key(中文原文)
    int slot = 0;            // 目标密钥槽(0=主槽)
    char input[256] = "";
    char confirm[256] = "";
    std::string errText;     // 空=无错误; 非空=显示(已是可_()的中文原文)
    bool wantFocus = false;  // 弹框首帧聚焦密码输入框
    bool cancelled = false;  // 一次性: 用户取消(渲染方消费后自动复位)
};

State& st() {
    static State s;
    return s;
}

}  // namespace

void openPwdDialog(const std::string& path, const std::string& titleKey,
                   int slot, PwdMode mode) {
    auto& s = st();
    // (#3036) 幂等: 同目标(path+slot+mode)弹框已开 → 跳过, 保住用户输入途中
    // 的内容不被清空(showImage gate 与启动前移 gate 会重复触发同一目标)。
    if (s.active && s.path == path && s.slot == slot && s.mode == mode) return;
    LOGD("[crypto] 弹密码框: %s slot=%d mode=%s\n", path.c_str(), slot,
         mode == PwdMode::SetPassword ? "set" : "unlock");
    s.active = true;
    s.mode = mode;
    s.path = path;
    s.titleKey = titleKey;
    s.slot = slot;
    s.input[0] = '\0';
    s.confirm[0] = '\0';
    s.errText.clear();
    s.cancelled = false;
    s.wantFocus = true;
}

void closePwdDialog() {
    auto& s = st();
    s.active = false;
    s.path.clear();
    s.titleKey.clear();
    s.errText.clear();
    s.input[0] = '\0';
    s.confirm[0] = '\0';
}

bool pwdDialogActive() { return st().active; }

bool pwdDialogJustCancelled() {
    auto& s = st();
    if (!s.cancelled) return false;
    s.cancelled = false;   // 一次性: 消费即复位
    return true;
}

bool renderPwdDialog() {
    auto& s = st();
    if (!s.active) return false;
    bool harvested = false;
    bool cancelled = false;

    // ---- 正常模式弹出(#3036风主令#15432/#15434): 项目窗口惯例 ----
    // 标准标题栏(可拖动移动 + X关闭按钮, 同 settings/hotreload_error 等
    // 全部既有窗口; 旧版自作主张 NoTitleBar+NoMove = 不可拖不可关"独占")。
    // X = 取消(Esc/取消按钮同语义)。宽度固定/高度自适应内容。
    const float winW = std::clamp(ImGui::GetIO().DisplaySize.x * 0.26f,
                                  uiPx(340.0f), uiPx(520.0f));
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(winW, 0.0f), ImGuiCond_Appearing);   // 高度自适应
    if (s.wantFocus) ImGui::SetNextWindowFocus();                        // 打开即焦点(密码输入)

    // fcc媒体面板风格(mp系色): 深底/圆角/细边/按钮配色与全程序一致
    // (标题栏同色融入面板, 无异色标题条)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, uiPx(9.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(uiPx(18.0f), uiPx(15.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, uiPx(6.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(uiPx(10.0f), uiPx(8.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(uiPx(8.0f), uiPx(8.0f)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(mpPopupBg(244)));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, ImGui::ColorConvertU32ToFloat4(mpPopupBg(244)));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImGui::ColorConvertU32ToFloat4(mpPopupBg(244)));
    ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed, ImGui::ColorConvertU32ToFloat4(mpPopupBg(244)));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(mpPopupBorder(230)));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(mpText(242)));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImGui::ColorConvertU32ToFloat4(mpTextDim2(238)));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImGui::ColorConvertU32ToFloat4(mpSeparator(200)));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGui::ColorConvertU32ToFloat4(mpFrameBg(238)));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImGui::ColorConvertU32ToFloat4(mpFrameBgHovered(238)));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImGui::ColorConvertU32ToFloat4(mpFrameBgActive(238)));
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(mpBtn(238)));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(mpBtnHovered(238)));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(mpBtnActive(238)));

    bool open = true;   // 标题栏X按钮(点X=open=false=取消)
    ImGuiWindowFlags wf = ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                          ImGuiWindowFlags_NoSavedSettings;
    if (!ImGui::Begin(_(s.titleKey.c_str()), &open, wf)) {
        ImGui::End();
        ImGui::PopStyleColor(14);
        ImGui::PopStyleVar(6);
        return false;
    }

    // 目标文件名(标题栏=动作名, 体内=目标文件上下文)
    {
        const char* p = s.path.c_str();
        const char* base = p;
        for (const char* q = p; *q; ++q)
            if (*q == '/' || *q == '\\') base = q + 1;
        if (*base) ImGui::TextDisabled("%s", base);
    }
    ImGui::Separator();

    bool enterSubmit = false;
    // ---- 排版(#15423风主令: 基本排版优先于样式) ----
    // 结构: [标签行] → [输入框(label空,撑满)] → [错误] → [按钮行右对齐:
    // 取消在左/主按钮(解锁/设定)在右(Windows惯例)] → [底部Esc/Enter提示]
    // 旧版错误: PushItemWidth(-1)把 InputText 的 label 挤出可视区=输入框
    // 光秃无说明; 按钮Dummy高度1px与按钮34px对齐生硬; 层级不明。
    auto pwdField = [&](const char* label, char* buf) {
        ImGui::TextDisabled("%s", label);                       // 标签独立行(小弱字)
        ImGui::Spacing();
        if (s.wantFocus) { ImGui::SetKeyboardFocusHere(0); s.wantFocus = false; }
        ImGui::PushItemWidth(-1.0f);                            // 框撑满(label传空防右侧渲染)
        bool entered = ImGui::InputText("", buf, 256,
                         ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopItemWidth();
        return entered;
    };
    ImGui::Spacing();
    if (s.mode == PwdMode::SetPassword) {
        // EnterReturnsTrue: 任一输入框按Enter都提交
        bool e1 = pwdField(_("密码"), s.input);
        ImGui::Spacing();
        bool e2 = pwdField(_("确认密码"), s.confirm);
        enterSubmit = e1 || e2;
        if (ImGui::IsItemHovered()) uiTip("%s", _("至少1个字符; 两次输入须一致"));
    } else {
        enterSubmit = pwdField(_("密码"), s.input);
        if (ImGui::IsItemHovered()) uiTip("%s", _("输入此文件的打开密码"));
    }

    if (!s.errText.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(mpInfoRed(255)), "%s",
                           _(s.errText.c_str()));
    }

    // 按钮行: 右对齐 — 取消(次)在左, 解锁/设定(主)在右; 等宽
    bool okClicked = false, cancelClicked = false;
    {
        ImGui::Spacing();
        ImGui::Spacing();
        const float gap = uiPx(10.0f);
        const float bw = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
        float spare = ImGui::GetContentRegionAvail().x - bw * 2 - gap;
        if (spare > 0.0f) {
            ImGui::Dummy(ImVec2(spare, uiPx(34.0f)));   // 占位保持行高(空白)
            ImGui::SameLine(spare, 0.0f);               // local_x=spare 回空白起点
        }
        cancelClicked = ImGui::Button(_("取消"), ImVec2(bw, uiPx(34.0f)));
        ImGui::SameLine(0.0f, gap);
        okClicked = ImGui::Button(s.mode == PwdMode::SetPassword ? _("设定") : _("解锁"),
                                  ImVec2(bw, uiPx(34.0f)));
        if (cancelClicked) cancelled = true;

        // Esc = 取消(全局, #15432根修: 旧版要求本窗持有焦点, 用户点弹框外
        // 后焦点转移 Esc 即失效="无法关闭"。密码框为本程序锁定期唯一
        // 活动输入, Esc 归它, 无焦点依赖。InputText 消费 Esc 亦关 —
        // 还原值无意义, 用户意图即退出)
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            cancelled = true;

        if (okClicked || enterSubmit) {
            std::string pwd = s.input;
            bool ok = false;
            std::string err;
            if (s.mode == PwdMode::SetPassword) {
                if (pwd != s.confirm) {
                    err = "两次输入的密码不一致";
                } else {
                    ok = fcp::crypto::setSlotPassword(s.path, s.slot, pwd, err);
                }
            } else {
                ok = fcp::crypto::unlockPassword(s.path, pwd, s.slot, err);
            }
            if (ok) {
                LOGD("[crypto] 密码校验通过: %s slot=%d mode=%s\n", s.path.c_str(), s.slot,
                     s.mode == PwdMode::SetPassword ? "set" : "unlock");
                harvested = true;
            } else {
                LOGD("[crypto] 密码校验失败: %s slot=%d err=%s\n", s.path.c_str(), s.slot, err.c_str());
                s.errText = err.empty() ? "密码错误" : err;
                s.wantFocus = true;   // 重聚焦便于连续重试
            }
        }
    }

    ImGui::End();
    ImGui::PopStyleColor(14);
    ImGui::PopStyleVar(6);

    if (harvested) closePwdDialog();
    if (cancelled || !open) {   // open=false: 标题栏X(同取消语义)
        s.cancelled = true;     // renderer 收割(一次性): 退出程序/弃保存
        closePwdDialog();
    }
    return harvested;
}

}  // namespace fcpui
