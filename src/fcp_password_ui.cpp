// ============================================================================
// fcp_password_ui.cpp — (#3038) 共享密码模态框实现
// OK点击=同步派生校验(Argon2id ~0.2-0.5s一次UI顿, 与打开大文件同量级,
// 免线程生命周期复杂度); 失败保留对话框显示错误供重试, 取消关闭。
// ============================================================================
#include "fcp_password_ui.h"
#include "fcp_crypto.h"
#include "i18n.h"
#include "log.h"      // LOGD: 弹框/解锁可观测(E2E冒烟断言点)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "imgui.h"
#include "ui_tooltip.h"   // uiTip悬浮提示

#include <cstring>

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
    bool wantOpen = false;   // 下一帧OpenPopup
    bool wantFocus = false;  // 弹框首帧聚焦密码输入框
};

State& st() {
    static State s;
    return s;
}

}  // namespace

void openPwdDialog(const std::string& path, const std::string& titleKey,
                   int slot, PwdMode mode) {
    auto& s = st();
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
    s.wantOpen = true;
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

bool renderPwdDialog() {
    auto& s = st();
    if (!s.active) return false;
    if (s.wantOpen) {
        ImGui::OpenPopup("##fcc_pwd_dlg");
        s.wantOpen = false;
    }
    bool harvested = false;
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.95f);
    if (ImGui::BeginPopupModal("##fcc_pwd_dlg", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        // 标题(加密类型语义由调用方titleKey决定)
        ImGui::Text("%s", _(s.titleKey.c_str()));
        ImGui::Separator();

    bool enterSubmit = false;
    if (s.wantFocus) { ImGui::SetKeyboardFocusHere(0); s.wantFocus = false; }  // 弹框即聚焦密码位
    if (s.mode == PwdMode::SetPassword) {
            // EnterReturnsTrue: 任一输入框按Enter都提交(本imgui版本无bool*出参重载)
            bool e1 = ImGui::InputText(_("密码"), s.input, sizeof(s.input),
                             ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
            bool e2 = ImGui::InputText(_("确认密码"), s.confirm, sizeof(s.confirm),
                             ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
            enterSubmit = e1 || e2;
            if (ImGui::IsItemHovered()) uiTip("%s", _("至少1个字符; 两次输入须一致"));
        } else {
            enterSubmit = ImGui::InputText(_("密码"), s.input, sizeof(s.input),
                             ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::IsItemHovered()) uiTip("%s", _("输入此文件的打开密码"));
        }

        if (!s.errText.empty()) {
            ImGui::TextColored(ImVec4(1.f, 0.45f, 0.40f, 1.f), "%s", _(s.errText.c_str()));
        }

        float w = ImGui::GetContentRegionAvail().x * 0.48f;
        bool okClicked = ImGui::Button(s.mode == PwdMode::SetPassword ? _("设定") : _("解锁"),
                                       ImVec2(w, 0));
        ImGui::SameLine();
        bool cancelClicked = ImGui::Button(_("取消"), ImVec2(w, 0));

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
                closePwdDialog();
            } else {
                LOGD("[crypto] 密码校验失败: %s slot=%d err=%s\n", s.path.c_str(), s.slot, err.c_str());
                s.errText = err.empty() ? "密码错误" : err;
                s.wantFocus = true;   // EnterReturnsTrue后输入位失焦: 重新聚焦便于连续重试
            }
        }
        if (cancelClicked) {
            closePwdDialog();
        }
        ImGui::EndPopup();
    }
    return harvested;
}

}  // namespace fcpui
